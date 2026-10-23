/* fz_chat - chat.c's receive path: chat_on_message (M_CHAT's text from another player, cleaned to valid
 * UTF-8 without control characters, 120 characters / 240 bytes) and chat_send, then the ring read back.
 * Input: [u8 player][text]. Stubs as in chat_test.c (no game memory is read on these paths). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "rf4s.h"
#include "chat.h"

uint8_t *g_base;
int  mp_player_index(void) { return 1; }
int  mp_chat_active(void) { return 1; }
int  mp_chat_usable(void) { return 1; }
void mp_chat_send(const char *text, int len)
{
    if (len <= 0 || len > CHAT_TEXT_BYTES - 1 || (int)strlen(text) != len) fuzz_fail("mp_chat_send(%d bytes, strlen %d)", len, (int)strlen(text));
}
int  overlay_is_open(void) { return 0; }
int  sleep_waiting(void) { return 0; }
int  events_lobby_waiting(void) { return 0; }
void overlay_note_text(const char *utf8) { (void)utf8; }
const char *hud_local_name(void) { return "Me"; }
const char *hud_player_name(int player) { (void)player; return "Name"; }
void hud_toast(const char *utf8) { (void)utf8; }
void mp_log(const char *fmt, ...) { (void)fmt; }

static int utf8_clean(const char *s)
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

const char *fuzz_name(void) { return "chat"; }

void fuzz_init(void)
{
    static const char s0[] = "\x02hello there", s1[] = "\x00\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E \xF0\x9F\x98\x80!",
                      s2[] = "\x03  spaced  \x01\x7F\x80\xC3",
                      s3[] = "\x01" "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    fuzz_seed(s0, sizeof s0 - 1);
    fuzz_seed(s1, sizeof s1 - 1);
    fuzz_seed(s2, sizeof s2 - 1);
    fuzz_seed(s3, sizeof s3 - 1);
    fuzz_token("\xF0\x9F\x98\x80", 4); fuzz_token("\xE6\x97\xA5", 3); fuzz_token("\xC3\xA9", 2);
    fuzz_set_max(1200);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    ChatLine l;
    char *z;
    if (!n) return;
    chat_on_message((int)(int8_t)data[0] % 5, (const char *)data + 1, (int)n - 1);
    if (chat_get(0, &l)) {
        if (!memchr(l.text, 0, sizeof l.text) || !memchr(l.name, 0, sizeof l.name)) fuzz_fail("a chat line not terminated");
        if (!utf8_clean(l.text)) fuzz_fail("a chat line kept malformed UTF-8 or a control character");
    }
    z = (char *)malloc(n);
    if (!z) return;
    memcpy(z, data + 1, n - 1);
    z[n - 1] = 0;
    chat_send(z);
    free(z);
    chat_get(CHAT_HISTORY - 1, &l);
    chat_get(-1, &l);
}
