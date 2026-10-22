/* chat.c - text chat between the players (DESIGN.md section 15, "Chat").
 *
 * T in the field (no field menu, no menu/talk/event input lock, the F9 panel closed) opens the chat
 * box (overlay.cpp); Enter sends, Escape cancels. It also opens while this player waits inside a scene
 * that holds it: in bed for the others (sleep.c, also a guest's scene held for the host's morning) and in
 * the festival lobby (events.c, op 559); the box swallows the keyboard and mp.c clears the pad block, so
 * the bed's cancel (getting up) cannot fire while typing. A message goes out as M_CHAT: a guest sends it to
 * the host, the host relays it to every other synced player (like M_EMOTE). Every PC keeps the last
 * CHAT_HISTORY lines with the sender's name as it was when the line arrived; hud.cpp draws the
 * newest lines (and a bubble over the sender's name tag), the F9 panel's "Chat" tab all of them.
 * mode=local: the echo (Player 2) says every message back. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "hud.h"
#include "overlay.h"
#include "chat.h"

int  mp_player_index(void);
void mp_chat_send(const char *text, int len);   /* mp.c: M_CHAT to the other players */
int  mp_chat_active(void);
int  sleep_waiting(void);          /* sleep.c: in bed waiting for the others / a scene held for the host's morning */
int  events_lobby_waiting(void);   /* events.c: held at op 559 in the festival lobby */

#define CHAT_INPUT_LOCK  0x40108u   /* ActorInner +0x758: menu, talk, event (hud.cpp HUD_INPUT_LOCK) */
#define CHAT_INNER_FLAGS 0x758
#define CHAT_GSF_NO_WORLD 0x401000u

static CRITICAL_SECTION s_lock;
static volatile LONG s_lockInit;
static ChatLine s_line[CHAT_HISTORY];   /* ring */
static int      s_head, s_count;
static uint32_t s_serial;

static void lock(void)
{
    if (InterlockedCompareExchange(&s_lockInit, 1, 0) == 0) { InitializeCriticalSection(&s_lock); s_lockInit = 2; }
    while (s_lockInit != 2) Sleep(0);
    EnterCriticalSection(&s_lock);
}
static void unlock(void) { LeaveCriticalSection(&s_lock); }

/* Valid UTF-8 only, no control characters, at most CHAT_MAX_CHARS characters, cut at a character
 * boundary; leading and trailing spaces dropped. Returns the length. */
static int clean(char *dst, const char *src, int len)
{
    int o = 0, chars = 0, i = 0;
    while (i < len && src[i] && chars < CHAT_MAX_CHARS) {
        unsigned char c = (unsigned char)src[i];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0, k;
        if (!n) { i++; continue; }                                   /* stray continuation byte */
        for (k = 1; k < n && i + k < len; k++) if (((unsigned char)src[i + k] & 0xC0) != 0x80) break;
        if (k < n) { i += k; continue; }                             /* truncated sequence */
        if (o + n > CHAT_TEXT_BYTES - 1) break;
        if (n == 1 && (c < 0x20 || c == 0x7F)) { i++; continue; }
        if (n == 1 && c == ' ' && o == 0) { i++; continue; }
        memcpy(dst + o, src + i, n); o += n; i += n; chars++;
    }
    while (o > 0 && dst[o - 1] == ' ') o--;
    dst[o] = 0;
    return o;
}

static void add_line(int player, const char *name, const char *text)
{
    ChatLine *l;
    lock();
    s_head = (s_head + 1) % CHAT_HISTORY;
    l = &s_line[s_head];
    memset(l, 0, sizeof *l);
    l->player = player;
    if (name && name[0]) snprintf(l->name, sizeof l->name, "%s", name);
    else snprintf(l->name, sizeof l->name, "Player %d", player + 1);
    snprintf(l->text, sizeof l->text, "%s", text);
    l->at = GetTickCount64();
    if (s_count < CHAT_HISTORY) s_count++;
    s_serial++;
    unlock();
    overlay_note_text(l->name);   /* their glyphs, before the next frame */
    overlay_note_text(text);
}

int mp_chat_usable(void);
int chat_active(void) { return mp_chat_active(); }

/* a scene holds this player while it waits for the others (the scene and its input lock are up, but
 * nothing there takes keys: the bed's cancel is read from the pad block, which mp.c clears while the box is
 * open) */
int chat_waiting(void) { return sleep_waiting() || events_lobby_waiting(); }

int chat_input_free(void)
{
    uint32_t f = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    uint8_t *me, *in;
    if (overlay_is_open() || !mp_chat_usable()) return 0;   /* also alone (2026-10-22): the line stays in this PC's log */
    if (f & CHAT_GSF_NO_WORLD) return 0;
    if (chat_waiting()) return 1;
    if (f & (GSF_FADE | GSF_ARRIVING | GSF_FIELD_MENU)) return 0;
    if (!RF4V(void *, RVA_g_currentMapTask) || RF4V(void *, RVA_g_currentScene)) return 0;
    me = RF4V(uint8_t *, RVA_g_playerActor);
    if (!me) return 0;
    __try {
        in = *(uint8_t **)(me + ACTOR_INNER);
        if (in && (*(uint32_t *)(in + CHAT_INNER_FLAGS) & CHAT_INPUT_LOCK)) return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

void chat_send(const char *utf8)
{
    char t[CHAT_TEXT_BYTES];
    int n = utf8 ? clean(t, utf8, (int)strlen(utf8)) : 0;
    if (!n) return;
    add_line(mp_player_index(), hud_local_name(), t);
    if (chat_active()) mp_chat_send(t, n);   /* alone: only this PC's log has it */
}

void chat_on_message(int player, const char *text, int len)
{
    char t[CHAT_TEXT_BYTES];
    if (player < 0 || player > 3 || !text || len <= 0) return;
    if (!clean(t, text, len)) return;
    add_line(player, hud_player_name(player), t);
}

int chat_count(void) { return s_count; }
uint32_t chat_serial(void) { return s_serial; }

int chat_get(int i, ChatLine *out)
{
    int ok = 0;
    lock();
    if (i >= 0 && i < s_count) {
        *out = s_line[(s_head - i + CHAT_HISTORY) % CHAT_HISTORY];
        ok = 1;
    }
    unlock();
    return ok;
}
