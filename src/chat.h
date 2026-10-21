/* Text chat between the players (chat.c). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M_CHAT 36   /* both: {u8 type, u8 from, u8 len, char text[len]} (UTF-8, no NUL); the host relays it to every other synced player */

#define CHAT_MAX_CHARS  120   /* characters a message may have */
#define CHAT_TEXT_BYTES 241   /* UTF-8 bytes + NUL (len is a u8: at most 240 on the wire) */
#define CHAT_HISTORY    200   /* lines kept for the F9 panel's "Chat" tab */

typedef struct {
    int      player;              /* network player index 0..3 (0 = host) */
    char     name[24];            /* the sender's name when it arrived (HUD_NAME_BYTES) */
    char     text[CHAT_TEXT_BYTES];
    uint64_t at;                  /* GetTickCount64 when it arrived */
} ChatLine;

int  chat_active(void);           /* someone to talk to (a session with another synced player, or mode=local) */
int  chat_input_free(void);       /* T may open the chat box: in the field, no menu, talk or event; or chat_waiting */
int  chat_waiting(void);          /* a scene holds this player while it waits (in bed, the festival lobby): chat works there */
void chat_send(const char *utf8); /* this PC's message: into the log, and out to the others */
void chat_on_message(int player, const char *text, int len);   /* another player's message (mp.c) */

/* the log (hud.cpp, overlay.cpp); 0 = no such line. i = 0 is the newest. */
int  chat_count(void);
int  chat_get(int i, ChatLine *out);
uint32_t chat_serial(void);       /* bumps on every new line (the panel scrolls to the bottom) */

#ifdef __cplusplus
}
#endif
