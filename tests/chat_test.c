/* chat.c test (DESIGN.md section 15 "Chat"): the text a message may carry, the history ring, sending,
 * and when T may open the box. chat.c runs against a fake RF4S image and stubs of what mp.c, hud.cpp
 * and overlay.cpp provide. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "chat.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the fake game and the stubs ---- */
uint8_t *g_base;
static int  s_active = 1, s_open, s_me = 2, s_sent, s_sentLen, s_toasts, s_bedWait, s_lobbyWait;
static char s_sentText[512], s_names[4][24] = { "Host", "", "Third", "" };

int  mp_player_index(void) { return s_me; }
int  mp_chat_active(void) { return s_active; }
int  mp_chat_usable(void) { return 1; }
void mp_chat_send(const char *text, int len) { s_sent++; s_sentLen = len; memcpy(s_sentText, text, (size_t)len); s_sentText[len] = 0; }
int  overlay_is_open(void) { return s_open; }
int  sleep_waiting(void) { return s_bedWait; }
int  events_lobby_waiting(void) { return s_lobbyWait; }
void overlay_note_text(const char *utf8) { (void)utf8; }
const char *hud_local_name(void) { return "Me"; }
const char *hud_player_name(int player) { return player >= 0 && player <= 3 ? s_names[player] : ""; }
void hud_toast(const char *utf8) { (void)utf8; s_toasts++; }
void mp_log(const char *fmt, ...) { (void)fmt; }

static int utf8_valid(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int n = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1, k;
        if (n < 0) return 0;
        for (k = 1; k <= n; k++) if ((p[k] & 0xC0) != 0x80) return 0;
        if (*p < 0x20 || *p == 0x7F) return 0;
        p += n + 1;
    }
    return 1;
}

static int newest(ChatLine *l) { return chat_get(0, l); }

int main(void)
{
    ChatLine l;
    char big[600];
    uint8_t player[0x800], inner[0x800];
    int i;
    uint32_t serial;

    g_base = (uint8_t *)VirtualAlloc(NULL, 0xEA0000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(g_base != NULL, "fake image");
    if (!g_base) return 1;

    /* 1. an empty log */
    CHECK(chat_count() == 0 && !chat_get(0, &l), "empty log");

    /* 2. another player's message: control characters and the edges' spaces dropped */
    chat_on_message(0, "  hi\tthere\x01 \x7F ", 15);
    CHECK(newest(&l) && !strcmp(l.text, "hithere") && l.player == 0 && !strcmp(l.name, "Host"),
          "cleaned \"%s\" from %d (%s)", l.text, l.player, l.name);

    /* 3. the sender's name as it was; unknown name -> "Player N" */
    chat_on_message(1, "yo", 2);
    CHECK(newest(&l) && !strcmp(l.name, "Player 2"), "fallback name \"%s\"", l.name);
    strcpy(s_names[1], "Later");
    CHECK(chat_get(0, &l) && !strcmp(l.name, "Player 2"), "a line keeps the name it arrived with");

    /* 4. bounds: at most CHAT_MAX_CHARS characters and CHAT_TEXT_BYTES - 1 bytes, cut at a character */
    memset(big, 'a', 255); big[255] = 0;
    chat_on_message(0, big, 255);
    CHECK(newest(&l) && (int)strlen(l.text) == CHAT_MAX_CHARS, "ASCII cut at %d chars (got %d)", CHAT_MAX_CHARS, (int)strlen(l.text));
    for (i = 0; i < 85; i++) memcpy(big + 3 * i, "\xE3\x81\x82", 3);   /* 85 x hiragana a = 255 bytes */
    chat_on_message(0, big, 255);
    CHECK(newest(&l) && strlen(l.text) == 240 && utf8_valid(l.text), "3-byte text cut at 240 bytes (got %d)", (int)strlen(l.text));
    for (i = 0; i < 60; i++) memcpy(big + 4 * i, "\xF0\x9F\x98\x80", 4);   /* 60 x 4-byte = 240 bytes */
    chat_on_message(0, big, 239);   /* the last character arrives cut short */
    CHECK(newest(&l) && strlen(l.text) == 236 && utf8_valid(l.text), "truncated last character dropped (got %d)", (int)strlen(l.text));

    /* 5. malformed UTF-8 never reaches the log */
    chat_on_message(0, "a\x80" "b\xC3" "c\xE3\x81" "d\xFF" "e", 11);
    CHECK(newest(&l) && utf8_valid(l.text) && !strcmp(l.text, "abcde"), "malformed bytes dropped (\"%s\")", l.text);

    /* 6. nothing left, a bad player or a bad length: no line */
    i = chat_count(); serial = chat_serial();
    chat_on_message(0, "  \x01 ", 4);
    chat_on_message(4, "x", 1);
    chat_on_message(-1, "x", 1);
    chat_on_message(0, "x", 0);
    chat_on_message(0, NULL, 3);
    CHECK(chat_count() == i && chat_serial() == serial, "empty / invalid messages kept out");

    /* 7. a NUL inside the wire text ends it (len counts bytes, not a C string) */
    chat_on_message(2, "ab\0cd", 5);
    CHECK(newest(&l) && !strcmp(l.text, "ab") && !strcmp(l.name, "Third"), "NUL ends the text (\"%s\")", l.text);

    /* 8. sending: cleaned, logged as this PC's player, handed to mp.c with its length */
    s_sent = 0;
    chat_send("  hello world  ");
    CHECK(s_sent == 1 && s_sentLen == 11 && !strcmp(s_sentText, "hello world"), "sent %d \"%s\" (%d)", s_sent, s_sentText, s_sentLen);
    CHECK(newest(&l) && l.player == s_me && !strcmp(l.name, "Me") && !strcmp(l.text, "hello world"), "own line logged");
    memset(big, 'b', 400); big[400] = 0;
    chat_send(big);
    CHECK(s_sentLen == CHAT_MAX_CHARS, "a long message goes out cut (%d)", s_sentLen);
    chat_send("   ");
    chat_send(NULL);
    CHECK(s_sent == 2, "blank messages are not sent");
    s_active = 0; s_toasts = 0; i = chat_count();
    chat_send("anyone?");
    CHECK(s_sent == 2 && s_toasts == 0 && chat_count() == i + 1, "alone: not sent, but in this PC's log");
    s_active = 1;

    /* 9. the ring keeps the newest CHAT_HISTORY lines, newest first */
    serial = chat_serial();
    for (i = 0; i < CHAT_HISTORY + 50; i++) { char t[16]; sprintf(t, "line %d", i); chat_on_message(3, t, (int)strlen(t)); }
    CHECK(chat_count() == CHAT_HISTORY, "count %d", chat_count());
    CHECK(chat_serial() == serial + CHAT_HISTORY + 50, "serial bumps per line");
    CHECK(chat_get(0, &l) && !strcmp(l.text, "line 249"), "newest \"%s\"", l.text);
    CHECK(chat_get(CHAT_HISTORY - 1, &l) && !strcmp(l.text, "line 50"), "oldest \"%s\"", l.text);
    CHECK(!chat_get(CHAT_HISTORY, &l) && !chat_get(-1, &l), "out of range");

    /* 10. T opens the box only in the field with input free */
    memset(player, 0, sizeof player); memset(inner, 0, sizeof inner);
    *(uint8_t **)(player + ACTOR_INNER) = inner;
    RF4V(uint8_t *, RVA_g_playerActor) = player;
    RF4V(void *, RVA_g_currentMapTask) = (void *)player;
    RF4V(void *, RVA_g_currentScene) = NULL;
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = 0;
    CHECK(chat_input_free(), "free in the field");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = GSF_FIELD_MENU;
    CHECK(!chat_input_free(), "field menu");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = GSF_FADE;
    CHECK(!chat_input_free(), "fade");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = GSF_ARRIVING;
    CHECK(!chat_input_free(), "arriving");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = 0x1000;
    CHECK(!chat_input_free(), "no world");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = 0;
    RF4V(void *, RVA_g_currentScene) = (void *)player;
    CHECK(!chat_input_free(), "scene");
    RF4V(void *, RVA_g_currentScene) = NULL;
    *(uint32_t *)(inner + 0x758) = 0x100;
    CHECK(!chat_input_free(), "talk / menu input lock");
    *(uint32_t *)(inner + 0x758) = 0;
    s_open = 1;
    CHECK(!chat_input_free(), "F9 panel open");
    s_open = 0; s_active = 0;
    CHECK(chat_input_free(), "alone: the box opens too");
    s_active = 1;
    RF4V(uint8_t *, RVA_g_playerActor) = NULL;
    CHECK(!chat_input_free(), "no player actor");
    RF4V(uint8_t *, RVA_g_playerActor) = (uint8_t *)(uintptr_t)0x10;   /* a bad pointer faults inside the guard */
    CHECK(!chat_input_free(), "faulting actor read");
    RF4V(uint8_t *, RVA_g_playerActor) = player;

    /* 11. waiting inside a scene that holds the player (in bed, the festival lobby): the scene and its
     * input lock are up, chat still opens; not with the panel open, nobody to talk to, or no world */
    RF4V(void *, RVA_g_currentScene) = (void *)player;
    *(uint32_t *)(inner + 0x758) = 0x40000;
    CHECK(!chat_input_free() && !chat_waiting(), "a scene without a wait");
    s_bedWait = 1;
    CHECK(chat_waiting() && chat_input_free(), "in bed waiting for the others");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = GSF_FADE | GSF_FIELD_MENU;
    CHECK(chat_input_free(), "in bed: the scene's own flags do not matter");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = 0x1000;
    CHECK(!chat_input_free(), "in bed but no world");
    RF4V(uint32_t, RVA_g_globalGameStateFlags) = 0;
    s_open = 1;
    CHECK(!chat_input_free(), "in bed, F9 panel open");
    s_open = 0; s_active = 0;
    CHECK(chat_input_free(), "in bed, alone: the box opens too");
    s_active = 1; s_bedWait = 0; s_lobbyWait = 1;
    CHECK(chat_waiting() && chat_input_free(), "festival lobby");
    s_lobbyWait = 0;
    CHECK(!chat_input_free(), "the wait is over: the scene blocks again");

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("all passed\n");
    return 0;
}
